/*
SCOPO: funzioni di MySQL con argomenti già valutati (testo, numeri, hash, date, lock con nome), una funzione C per
       funzione SQL. La tabella g_my_funcs (nome -> funzione) si consulta una volta per nodo (ASTExpr.fmine): prima
       ogni chiamata scorreva una catena di confronti fra nomi (CR-M2). Le funzioni rimaste nella catena di
       eval_mysql_vals (eval.c) hanno eval = NULL: parti di una data, REGEXP_*, funzioni matematiche a tabella.
       Diviso da eval.c (CR-M6); tipi e funzioni comuni in exec_int.h.
*/
#include "exec_int.h"

#define S(i) ev_s(&a[i])
#define N(i) ev_as_num(&a[i])
#define I(i) ((long long)ev_as_num(&a[i]))

static bool my_isnull(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    ev_int(out, a[0].null ? 1 : 0); return true;
}

static bool my_any_value(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    if (a[0].null) ev_null(out); else ev_copy(out, &a[0]); return true;
}

// LAST_INSERT_ID(x): lo imposta e lo restituisce
static bool my_last_insert_id(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    if (na == 1 && !a[0].null) g_last_insert_id = (int64_t)N(0);
    ev_int(out, g_last_insert_id);
    return true;
}

static bool my_quote(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    TextBuf tb = {0};
    if (a[0].null) { ev_set_text(c, out, "NULL", 4); return true; }
    tb_put(&tb, "'", 1);
    for (const char* p = S(0); *p; p++) { if (*p == '\'' || *p == '\\') tb_put(&tb, "\\", 1); tb_put(&tb, p, 1); }
    tb_put(&tb, "'", 1);
    tb_result(c, out, &tb);
    return true;
}

// LOCATE(sub, s [, pos]), INSTR(s, sub): posizione (1..), 0 = no
static bool my_locate(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    const char* f = e->func;
    const size_t flen = strlen(f);
    const char* sub = FIS("INSTR") ? S(1) : S(0);
    const char* s = FIS("INSTR") ? S(0) : S(1);
    long long from = na > 2 ? I(2) : 1;
    if (from < 1) { ev_int(out, 0); return true; }
    const char* start = utf8_at(s, (int)(from - 1));
    const char* hit = NULL;
    size_t sl = strlen(sub);
    for (const char* p = start; *p && !hit; p++) if (!strncasecmp(p, sub, sl)) hit = p;
    if (!sl) hit = start;
    if (!hit) { ev_int(out, 0); return true; }
    int pos = 1;
    for (const char* p = s; p < hit; p++) if (((unsigned char)*p & 0xC0) != 0x80) pos++;
    ev_int(out, pos);
    return true;
}

static bool my_lpad(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    const char* f = e->func;
    TextBuf tb = {0};
    const char* s = S(0);
    long long len = I(1);
    const char* pad = S(2);
    int sl = utf8_len(s);
    if (len < 0) { ev_null(out); return true; }
    if (sl >= len) { const char* end = utf8_at(s, (int)len); ev_set_text(c, out, s, (size_t)(end - s)); return true; }
    if (!*pad) { ev_null(out); return true; }
    long long need = len - sl;
    TextBuf padb = {0};
    for (long long k = 0; k < need; ) {
        const char* p = pad;
        while (*p && k < need) { const char* q = utf8_at(p, 1); tb_put(&padb, p, (size_t)(q - p)); p = q; k++; }
    }
    if (f[0] == 'L') { tb_put(&tb, padb.p ? padb.p : "", padb.n); tb_put(&tb, s, strlen(s)); }
    else { tb_put(&tb, s, strlen(s)); tb_put(&tb, padb.p ? padb.p : "", padb.n); }
    free(padb.p);
    tb_result(c, out, &tb);
    return true;
}

// INSERT(str, pos, len, new) come MySQL
static bool my_insert(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    TextBuf tb = {0};
    const char* s = S(0);
    int chars = utf8_chars(s);
    double dp = N(1), dl = N(2);
    if (dp < 1 || dp > chars) { ev_set_text(c, out, s, strlen(s)); return true; }   // posizione fuori: intatta
    int64_t pos = (int64_t)dp;
    int64_t len = dl < 0 || dl > chars ? chars : (int64_t)dl;                     // negativa o oltre: fino in fondo
    if (len > chars - pos + 1) len = chars - pos + 1;
    const char* b0 = utf8_at(s, (int)(pos - 1));
    const char* b1 = utf8_at(b0, (int)len);
    tb_put(&tb, s, (size_t)(b0 - s));
    tb_put(&tb, S(3), strlen(S(3)));
    tb_put(&tb, b1, strlen(b1));
    tb_result(c, out, &tb);
    return true;
}

static bool my_repeat(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    const char* f = e->func;
    TextBuf tb = {0};
    bool sp = f[0] == 'S';
    long long n = sp ? I(0) : I(1);
    const char* s = sp ? " " : S(0);
    size_t l = strlen(s);
    if (n <= 0 || !l) { ev_set_text(c, out, "", 0); return true; }
    if ((size_t)n * l > SV_MAX_TEXT_BYTES) { ctx_error(c, "%s", "Result of REPEAT is too long"); ev_null(out); return true; }
    for (long long i = 0; i < n; i++) tb_put(&tb, s, l);
    tb_result(c, out, &tb);
    return true;
}

// FIELD(x, a, b, ...): posizione di x (0 = assente)
static bool my_field(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    if (a[0].null) { ev_int(out, 0); return true; }
    for (int i = 1; i < na; i++) if (!a[i].null && ev_cmp(&a[0], &a[i]) == 0) { ev_int(out, i); return true; }
    ev_int(out, 0);
    return true;
}

static bool my_elt(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    long long k = a[0].null ? 0 : I(0);
    if (k < 1 || k >= na || a[k].null) { ev_null(out); return true; }
    ev_copy(out, &a[k]);
    return true;
}

// FIND_IN_SET('b', 'a,b,c') = 2
static bool my_find_in_set(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    const char* x = S(0);
    const char* list = S(1);
    size_t xl = strlen(x);
    int pos = 1;
    for (const char* p = list; ; pos++) {
        const char* comma = strchr(p, ',');
        size_t l = comma ? (size_t)(comma - p) : strlen(p);
        if (l == xl && !strncasecmp(p, x, l)) { ev_int(out, *list ? pos : 0); return true; }
        if (!comma) break;
        p = comma + 1;
    }
    ev_int(out, 0);
    return true;
}

// SUBSTRING_INDEX('a.b.c', '.', 2) = 'a.b'
static bool my_substring_index(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    const char* s = S(0);
    const char* d = S(1);
    long long n = I(2);
    size_t dl = strlen(d), sl = strlen(s);
    if (!dl || n == 0) { ev_set_text(c, out, "", 0); return true; }
    if (n > 0) {
        const char* p = s;
        for (long long k = 0; k < n; k++) {
            const char* hit = strstr(p, d);
            if (!hit) { ev_set_text(c, out, s, sl); return true; }
            if (k == n - 1) { ev_set_text(c, out, s, (size_t)(hit - s)); return true; }
            p = hit + dl;
        }
    } else {
        long long want = -n, found = 0;
        for (size_t i = sl; i >= dl && i-- > 0; ) {
            if (i + dl <= sl && !strncmp(s + i, d, dl)) {
                if (++found == want) { ev_set_text(c, out, s + i + dl, sl - i - dl); return true; }
            }
            if (i == 0) break;
        }
        ev_set_text(c, out, s, sl);
        return true;
    }
    ev_set_text(c, out, s, sl);
    return true;
}

static bool my_ascii(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    ev_int(out, (unsigned char)S(0)[0]);
    return true;
}

// MySQL: i byte del primo carattere come numero (ORD('à') = 50080)
static bool my_ord(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    const unsigned char* u = (const unsigned char*)S(0);
    int n = !u[0] ? 0 : u[0] < 0x80 ? 1 : u[0] >= 0xF0 ? 4 : u[0] >= 0xE0 ? 3 : u[0] >= 0xC0 ? 2 : 1;
    int64_t v = 0;
    for (int i = 0; i < n && u[i]; i++) v = v * 256 + u[i];
    ev_int(out, v);
    return true;
}

// byte veri, anche CHAR(0) (binesc.h)
static bool my_char(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    TextBuf tb = {0};
    for (int i = 0; i < na; i++) if (!a[i].null) { long long v = I(i); char e2[2] = {0}; tb_put(&tb, e2, sv_bin_put((uint8_t)(v & 0xff), e2)); }
    tb_result(c, out, &tb);
    return true;
}

static bool my_hex(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    char b[128];
    TextBuf tb = {0};
    if (a[0].is_num) { snprintf(b, sizeof(b), "%llX", (unsigned long long)I(0)); ev_set_text(c, out, b, strlen(b)); return true; }
    const char* s = S(0);
    static const char H[] = "0123456789ABCDEF";
    for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
        unsigned char by = *p;
        if (by == SV_BIN_ESC && (p[1] == 0x80 || p[1] == 0x81)) { by = p[1] == 0x80 ? 0 : SV_BIN_ESC; p++; }   // byte vero
        char h[2] = { H[by >> 4], H[by & 15] };
        tb_put(&tb, h, 2);
    }
    tb_result(c, out, &tb);
    return true;
}

static bool my_unhex(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    TextBuf tb = {0};
    const char* s = S(0);
    size_t l = strlen(s);
    if (l % 2) { ev_null(out); return true; }
    for (size_t i = 0; i < l; i += 2) {
        int hi = isdigit((unsigned char)s[i]) ? s[i] - '0' : isxdigit((unsigned char)s[i]) ? (tolower((unsigned char)s[i]) - 'a' + 10) : -1;
        int lo = isdigit((unsigned char)s[i + 1]) ? s[i + 1] - '0' : isxdigit((unsigned char)s[i + 1]) ? (tolower((unsigned char)s[i + 1]) - 'a' + 10) : -1;
        if (hi < 0 || lo < 0) { free(tb.p); ev_null(out); return true; }
        char e2[2] = {0};
        tb_put(&tb, e2, sv_bin_put((uint8_t)(hi * 16 + lo), e2));
    }
    tb_result(c, out, &tb);
    return true;
}

static bool my_md5(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    const char* f = e->func;
    const size_t flen = strlen(f);
    TextBuf tb = {0};
    const char* s0 = S(0);
    size_t sl0 = strlen(s0);
    char* s = sv_malloc(sl0 + 1);                              // i byte veri (binesc.h)
    if (!s) { ev_null(out); return true; }
    size_t sl = sv_bin_decode(s0, sl0, s);
    uint8_t h[32];
    size_t hl;
    if (f[0] == 'M') { md5_bytes((const uint8_t*)s, sl, h); hl = 16; }
    else if (FIS("SHA2")) {
        long long bits = I(1);
        if (bits != 256 && bits != 0) { free(s); ev_null(out); return true; }
        auth_sha256(s, sl, h); hl = 32;
    } else { auth_sha1(s, sl, h); hl = 20; }
    free(s);
    hex_into(&tb, h, hl);
    tb_result(c, out, &tb);
    return true;
}

static bool my_crc32(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    const char* s0 = S(0);
    size_t l0 = strlen(s0);
    char* s = sv_malloc(l0 + 1);
    if (!s) { ev_null(out); return true; }
    ev_int(out, crc32_bytes((const uint8_t*)s, sv_bin_decode(s0, l0, s)));
    free(s);
    return true;
}

static bool my_to_base64(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    TextBuf tb = {0};
    const char* s0 = S(0);
    size_t l0 = strlen(s0);
    unsigned char* s = sv_malloc(l0 + 1);
    if (!s) { ev_null(out); return true; }
    size_t l = sv_bin_decode(s0, l0, (char*)s);
    for (size_t i = 0; i < l; i += 3) {
        uint32_t v = (uint32_t)s[i] << 16 | (i + 1 < l ? (uint32_t)s[i + 1] << 8 : 0) | (i + 2 < l ? s[i + 2] : 0);
        char q[4] = { B64[v >> 18], B64[(v >> 12) & 63], i + 1 < l ? B64[(v >> 6) & 63] : '=', i + 2 < l ? B64[v & 63] : '=' };
        tb_put(&tb, q, 4);
    }
    free(s);
    tb_result(c, out, &tb);
    return true;
}

static bool my_from_base64(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    TextBuf tb = {0};
    const char* s = S(0);
    uint32_t acc = 0;
    int bits = 0;
    for (const char* p = s; *p; p++) {
        const char* k = strchr(B64, *p);
        if (*p == '=' || isspace((unsigned char)*p)) continue;
        if (!k || !*p) { free(tb.p); ev_null(out); return true; }
        acc = acc << 6 | (uint32_t)(k - B64);
        bits += 6;
        if (bits >= 8) { bits -= 8; char e2[2] = {0}; tb_put(&tb, e2, sv_bin_put((uint8_t)((acc >> bits) & 0xff), e2)); }
    }
    tb_result(c, out, &tb);
    return true;
}

static bool my_strcmp(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    int r = strcmp(S(0), S(1));
    ev_int(out, r < 0 ? -1 : r > 0);
    return true;
}

// FORMAT(1234567.891, 2) = '1,234,567.89'
static bool my_format(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    TextBuf tb = {0};
    long long d = I(1);
    if (d < 0) d = 0;
    if (d > 30) d = 30;
    // arrotondamento decimale, a metà lontano dallo zero come MySQL: con printf su un double FORMAT(0.5, 0) = '0',
    // FORMAT(2.5, 0) = '2', FORMAT(1.005, 2) = '1.00' (MySQL: 1, 3, 1.01)
    char num[DEC_LIMBS * 9 + 80];
    Dec dx, dr;
    bool okd = ev_get_dec(&a[0], &dx);
    if (!okd) { char tmp[64]; snprintf(tmp, sizeof(tmp), "%.15g", N(0)); okd = dec_parse(tmp, &dx); }
    if (okd && dec_round(&dx, (int)d, &dr)) dec_format(&dr, num, sizeof(num));
    else snprintf(num, sizeof(num), "%.*f", (int)d, N(0));
    char* dot = strchr(num, '.');
    size_t il = dot ? (size_t)(dot - num) : strlen(num);
    size_t start = num[0] == '-' ? 1 : 0;
    if (start) tb_put(&tb, "-", 1);
    for (size_t i = start; i < il; i++) {
        tb_put(&tb, &num[i], 1);
        size_t left = il - i - 1;
        if (left && left % 3 == 0) tb_put(&tb, ",", 1);
    }
    if (dot) tb_put(&tb, dot, strlen(dot));
    tb_result(c, out, &tb);
    return true;
}

static bool my_bit_length(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    ev_int(out, (int64_t)sv_bin_len(S(0)) * 8);
    return true;
}

static bool my_octet_length(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    ev_int(out, (int64_t)sv_bin_len(S(0)));
    return true;
}

static bool my_charset(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    ev_set_text(c, out, "utf8mb4", 7); return true;
}

static bool my_collation(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    ev_set_text(c, out, "utf8mb4_general_ci", 18); return true;
}

static bool my_bin(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    const char* f = e->func;
    char b[128];
    unsigned long long v = (unsigned long long)I(0);
    int base = f[0] == 'B' ? 2 : 8;
    char tmp[70];
    int k = 0;
    do { tmp[k++] = (char)('0' + (int)(v % (unsigned)base)); v /= (unsigned)base; } while (v && k < 69);
    for (int i = 0; i < k; i++) b[i] = tmp[k - 1 - i];
    b[k] = '\0';
    ev_set_text(c, out, b, (size_t)k);
    return true;
}

static bool my_inet_aton(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    unsigned x[4];
    if (sscanf(S(0), "%u.%u.%u.%u", &x[0], &x[1], &x[2], &x[3]) != 4 || x[0] > 255 || x[1] > 255 || x[2] > 255 || x[3] > 255) { ev_null(out); return true; }
    ev_int(out, (int64_t)x[0] << 24 | x[1] << 16 | x[2] << 8 | x[3]);
    return true;
}

static bool my_inet_ntoa(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    char b[128];
    long long v = I(0);
    if (v < 0 || v > 4294967295LL) { ev_null(out); return true; }
    snprintf(b, sizeof(b), "%lld.%lld.%lld.%lld", v >> 24 & 255, v >> 16 & 255, v >> 8 & 255, v & 255);
    ev_set_text(c, out, b, strlen(b));
    return true;
}

// TRIM(LEADING|TRAILING|BOTH x FROM s)
static bool my_trim_ex(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    const char* s = S(0);
    const char* r = S(1);
    const char* mode = S(2);
    size_t rl = strlen(r), sl = strlen(s);
    const char* p = s;
    const char* end = s + sl;
    if (rl && strcmp(mode, "TRAILING")) while ((size_t)(end - p) >= rl && !strncmp(p, r, rl)) p += rl;
    if (rl && strcmp(mode, "LEADING")) while ((size_t)(end - p) >= rl && !strncmp(end - rl, r, rl)) end -= rl;
    ev_set_text(c, out, p, (size_t)(end - p));
    return true;
}

// numeri
static bool my_rand(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    srand((unsigned)I(0));
    ev_num(out, (double)rand() / ((double)RAND_MAX + 1.0));
    return true;
}

// decimale esatto di un operando di DIV: un DECIMAL, un intero o un testo numerico (MySQL converte il testo)
static bool intdiv_dec(const EvalVal* v, Dec* d) {
    if (ev_get_dec(v, d)) return true;
    return !v->is_num && v->str && dec_parse(v->str, d);
}

// a DIV b: esatto per interi e decimali (AUD-3: prima un double)
static bool my_intdiv(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    // con un operando UNSIGNED il risultato è UNSIGNED (anche con un DECIMAL o un testo, come MySQL): un quoziente
    // negativo o oltre 2^64-1 è l'errore 1690 (CR-B10)
    if (a[0].is_unsigned || a[1].is_unsigned) {
        Dec dx, dy, dq;
        uint64_t uv;
        if (intdiv_dec(&a[0], &dx) && intdiv_dec(&a[1], &dy)) {
            if (dec_is_zero(&dy)) { ev_null(out); return true; }
            if (dec_intdiv(&dx, &dy, &dq) && dec_to_u64(&dq, &uv)) { ev_unsigned(c, out, uv); return true; }
            ctx_error(c, "%s", "BIGINT UNSIGNED value is out of range in 'DIV'");
            ev_null(out);
            return true;
        }
    }
    if (a[0].is_int && a[1].is_int) {
        if (a[1].inum == 0) { ev_null(out); return true; }
        if (a[0].inum == INT64_MIN && a[1].inum == -1) { ctx_error(c, "%s", "BIGINT value is out of range in 'DIV'"); ev_null(out); return true; }
        ev_int(out, a[0].inum / a[1].inum);
        return true;
    }
    Dec dx, dy, dq;
    if (ev_dec_pair(&a[0], &a[1], &dx, &dy)) {
        int64_t iv;
        if (dec_is_zero(&dy)) { ev_null(out); return true; }
        if (!dec_intdiv(&dx, &dy, &dq) || !dec_to_i64(&dq, &iv)) { ctx_error(c, "%s", "BIGINT value is out of range in 'DIV'"); ev_null(out); return true; }
        ev_int(out, iv);
        return true;
    }
    double y = N(1);
    if (y == 0) { ev_null(out); return true; }
    ev_int(out, (int64_t)(N(0) / y));
    return true;
}

static bool my_greatest(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    const char* f = e->func;
    bool g = f[0] == 'G';
    int best = 0;
    for (int i = 1; i < na; i++) { int r = ev_cmp(&a[i], &a[best]); if (g ? r > 0 : r < 0) best = i; }
    ev_copy(out, &a[best]);
    return true;
}

static bool my_truncate(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    long long d = I(1);
    if (a[0].is_dec) {                                        // decimale: esatto, con d cifre (P1.9)
        Dec xd, r;
        int dd = d > DEC_MAX_SCALE ? DEC_MAX_SCALE : d < -60 ? -60 : (int)d;
        if (ev_get_dec(&a[0], &xd) && dec_trunc(&xd, dd, &r)) { ev_dec(out, &r); return true; }
    }
    double x = N(0), p = pow(10.0, (double)d);
    double r = x >= 0 ? floor(x * p) / p : ceil(x * p) / p;
    if (d <= 0 && fabs(r) < 9e18) ev_int(out, (int64_t)r); else ev_num(out, r);
    return true;
}

// LOG(x) = ln, LOG(b, x)
static bool my_log(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    if (na == 1) { if (N(0) <= 0) ev_null(out); else ev_num(out, log(N(0))); return true; }
    if (N(0) <= 0 || N(0) == 1 || N(1) <= 0) { ev_null(out); return true; }
    ev_num(out, log(N(1)) / log(N(0)));
    return true;
}

static bool my_atan(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    ev_num(out, na == 2 ? atan2(N(0), N(1)) : atan(N(0))); return true;
}

// CAST(x AS tipo)
static bool my_cast(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    char b[128];
    if (a[0].null) { ev_null(out); return true; }
    const char* ty = S(1);
    if (!strncmp(ty, "SIGNED", 6) || !strncmp(ty, "UNSIGNED", 8) || !strncmp(ty, "INT", 3) || !strcmp(ty, "YEAR")) {
        bool uns = !strncmp(ty, "UNSIGNED", 8);
        int64_t x;
        if (a[0].is_int) x = a[0].inum;
        else if (a[0].is_num) {
            double v = N(0);
            if (uns && v >= 9223372036854775808.0) { ev_unsigned(c, out, v >= 18446744073709551615.0 ? UINT64_MAX : (uint64_t)v); return true; }
            v = v < 0 ? ceil(v - 0.5) : floor(v + 0.5);
            x = v >= 9223372036854775807.0 ? INT64_MAX : v <= -9223372036854775808.0 ? INT64_MIN : (int64_t)v;
        } else {                                            // testo: come MySQL, la parte intera iniziale
            const char* t = S(0);
            while (*t == ' ') t++;
            if (uns && *t != '-') { ev_unsigned(c, out, (uint64_t)strtoull(t, NULL, 10)); return true; }
            x = (int64_t)strtoll(t, NULL, 10);
        }
        // UNSIGNED come MySQL: un negativo vale modulo 2^64 (CAST(-1 AS UNSIGNED) = 18446744073709551615)
        if (uns) ev_unsigned(c, out, (uint64_t)x); else ev_int(out, x);
        return true;
    }
    if (!strncmp(ty, "DECIMAL", 7) || !strncmp(ty, "NUMERIC", 7)) {
        int p = 10, sc = 0;
        sscanf(ty, "%*[A-Z] ( %d , %d", &p, &sc);
        sscanf(ty, "%*[A-Z](%d,%d", &p, &sc);
        // dal valore esatto: interi, decimali e testo numerico (AUD-3: prima dal double, 1e+35 al posto di 35 cifre)
        Dec cx, cr;
        if (sc > DEC_MAX_SCALE) sc = DEC_MAX_SCALE;
        if (sc < 0) sc = 0;
        if ((ev_get_dec(&a[0], &cx) || (!a[0].is_num && dec_parse(S(0), &cx))) && dec_round(&cx, sc, &cr)) {
            ev_dec(out, &cr);
            return true;
        }
        char buf[120];
        snprintf(buf, sizeof(buf), "%.17g", N(0));
        char rnd[160];
        bool exact = decimal_round(buf, sc, rnd, sizeof(rnd));
        if (exact) ev_set_text(c, out, rnd, strlen(rnd)); else ev_num(out, N(0));
        out->is_num = true;
        out->is_dec = exact;
        out->num = N(0);
        return true;
    }
    if (!strcmp(ty, "DOUBLE") || !strcmp(ty, "FLOAT") || !strcmp(ty, "REAL")) { ev_num(out, N(0)); return true; }
    if (!strcmp(ty, "DATE") || !strcmp(ty, "DATETIME") || !strncmp(ty, "DATETIME(", 9) || !strcmp(ty, "TIME")) {
        MyDT t;
        if (!mydt_parse(S(0), &t)) { ev_null(out); return true; }
        if (!strcmp(ty, "TIME")) snprintf(b, sizeof(b), "%02d:%02d:%02d", t.h, t.mi, t.s);
        else mydt_text(&t, strcmp(ty, "DATE") != 0, b, sizeof(b));
        ev_set_text(c, out, b, strlen(b));
        return true;
    }
    if (!strcmp(ty, "JSON")) {                          // come MySQL: testo JSON valido, in forma normalizzata
        if (a[0].is_num) { ev_set_text(c, out, S(0), strlen(S(0))); return true; }
        if (!sj_valid(S(0))) { ctx_error(c, "%s", "Invalid JSON text in argument 1 to function cast_as_json"); ev_null(out); return true; }
        char* nj = sj_normalize(S(0), strlen(S(0)));
        if (!nj) { ctx_error(c, "%s", "Out of memory"); ev_null(out); return true; }
        ev_set_text(c, out, nj, strlen(nj));
        free(nj);
        return true;
    }
    // CHAR[(n)], BINARY, NCHAR: testo
    const char* s = S(0);
    int n = -1;
    if (sscanf(ty, "%*[A-Z](%d)", &n) == 1 && n >= 0) { const char* end = utf8_at(s, n); ev_set_text(c, out, s, (size_t)(end - s)); return true; }
    ev_set_text(c, out, s, strlen(s));
    return true;
}

// date
static bool my_unix_timestamp(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    MyDT t;
    if (!mydt_parse(S(0), &t) || !t.has_date) { ev_int(out, 0); return true; }
    long long local = mydt_secs(&t);
    ev_int(out, local - tz_offset((time_t)local));
    return true;
}

static bool my_from_unixtime(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    char b[128];
    TextBuf tb = {0};
    long long secs = I(0);
    MyDT t;
    mydt_from_secs(secs + tz_offset((time_t)secs), &t);
    t.has_time = true;
    if (na > 1) { date_format_into(&t, S(1), &tb); tb_result(c, out, &tb); return true; }
    mydt_text(&t, true, b, sizeof(b));
    ev_set_text(c, out, b, strlen(b));
    return true;
}

static bool my_str_to_date(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    char b[128];
    MyDT t;
    if (!str_to_date(S(0), S(1), &t)) { ev_null(out); return true; }
    mydt_text(&t, t.has_time, b, sizeof(b));
    ev_set_text(c, out, b, strlen(b));
    return true;
}

static bool my_sec_to_time(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    char b[128];
    long long v = I(0);
    bool neg = v < 0;
    if (neg) v = -v;
    snprintf(b, sizeof(b), "%s%02lld:%02lld:%02lld", neg ? "-" : "", v / 3600, v / 60 % 60, v % 60);
    ev_set_text(c, out, b, strlen(b));
    return true;
}

static bool my_makedate(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    char b[128];
    long long y = I(0), doy = I(1);
    if (doy < 1) { ev_null(out); return true; }
    MyDT t;
    mydt_from_secs((days_from_civil(y, 1, 1) + doy - 1) * 86400LL, &t);
    mydt_text(&t, false, b, sizeof(b));
    ev_set_text(c, out, b, strlen(b));
    return true;
}

static bool my_maketime(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    char b[128];
    snprintf(b, sizeof(b), "%02lld:%02lld:%02lld", I(0), I(1), I(2)); ev_set_text(c, out, b, strlen(b)); return true;
}

static bool my_from_days(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    char b[128];
    MyDT t;
    mydt_from_secs((I(0) - 719528) * 86400LL, &t);
    mydt_text(&t, false, b, sizeof(b));
    ev_set_text(c, out, b, strlen(b));
    return true;
}

static bool my_convert_tz(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    ev_copy(out, &a[0]);
    return true;
    // fusi orari: niente tabelle, il valore resta;
}

static bool my___interval(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    ctx_error(c, "%s", "INTERVAL can only be used with DATE_ADD / DATE_SUB or + / -"); ev_null(out); return true;
}

static bool my_date_add(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    const char* f = e->func;
    const size_t flen = strlen(f);
    char b[128];
    int sign = (FIS("DATE_SUB") || FIS("SUBDATE")) ? -1 : 1;
    MyDT t;
    if (!mydt_parse(S(0), &t) || !t.has_date) { ev_null(out); return true; }
    const char* unit = "DAY";
    EvalVal iv;
    const char* amount;
    ASTExpr* ie = e->args[1];
    if (ie->type == EXPR_FUNC && !strcmp(ie->func, "__INTERVAL")) {
        eval_expr(ie->args[0], c, &iv);
        if (iv.null) { ev_null(out); return true; }
        amount = ev_s(&iv);
        unit = ie->args[1]->str_val;
    } else amount = S(1);                                  // ADDDATE(d, n): giorni
    char amt[64];
    sv_strlcpy(amt, sizeof(amt), amount);
    bool date_only = !t.has_time && (!strcmp(unit, "DAY") || !strcmp(unit, "WEEK") || !strcmp(unit, "MONTH") ||
                                     !strcmp(unit, "QUARTER") || !strcmp(unit, "YEAR") || !strcmp(unit, "YEAR_MONTH"));
    if (!mydt_add(&t, unit, amt, sign)) { ev_null(out); return true; }
    mydt_text(&t, !date_only, b, sizeof(b));
    ev_set_text(c, out, b, strlen(b));
    return true;
}

static bool my_datediff(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    MyDT x, y;
    if (!mydt_parse(S(0), &x) || !mydt_parse(S(1), &y)) { ev_null(out); return true; }
    ev_int(out, days_from_civil(x.y, x.mo, x.d) - days_from_civil(y.y, y.mo, y.d));
    return true;
}

static bool my_timediff(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    char b[128];
    MyDT x, y;
    if (!mydt_parse(S(0), &x) || !mydt_parse(S(1), &y)) { ev_null(out); return true; }
    long long d = (x.has_date ? mydt_secs(&x) : x.h * 3600LL + x.mi * 60 + x.s) - (y.has_date ? mydt_secs(&y) : y.h * 3600LL + y.mi * 60 + y.s);
    bool neg = d < 0;
    if (neg) d = -d;
    snprintf(b, sizeof(b), "%s%02lld:%02lld:%02lld", neg ? "-" : "", d / 3600, d / 60 % 60, d % 60);
    ev_set_text(c, out, b, strlen(b));
    return true;
}

// (a, b, unità) dopo il parser
static bool my_timestampdiff(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    MyDT x, y;
    if (!mydt_parse(S(0), &x) || !mydt_parse(S(1), &y)) { ev_null(out); return true; }
    const char* u = S(2);
    long long sx = mydt_secs(&x), sy = mydt_secs(&y);
    if (!strcmp(u, "MONTH") || !strcmp(u, "QUARTER") || !strcmp(u, "YEAR")) {
        long long m = ((long long)y.y * 12 + y.mo) - ((long long)x.y * 12 + x.mo);
        // mese incompleto: non conta
        long long rest_y = (long long)y.d * 86400 + y.h * 3600 + y.mi * 60 + y.s, rest_x = (long long)x.d * 86400 + x.h * 3600 + x.mi * 60 + x.s;
        if (m > 0 && rest_y < rest_x) m--;
        else if (m < 0 && rest_y > rest_x) m++;
        ev_int(out, !strcmp(u, "MONTH") ? m : !strcmp(u, "QUARTER") ? m / 3 : m / 12);
        return true;
    }
    long long d = sy - sx;
    long long div = !strcmp(u, "SECOND") ? 1 : !strcmp(u, "MINUTE") ? 60 : !strcmp(u, "HOUR") ? 3600 : !strcmp(u, "DAY") ? 86400 :
                    !strcmp(u, "WEEK") ? 604800 : !strcmp(u, "MICROSECOND") ? 0 : -1;
    if (div < 0) { ctx_error(c, "Unknown unit %s in TIMESTAMPDIFF", u); ev_null(out); return true; }
    ev_int(out, div == 0 ? d * 1000000 : d / div);
    return true;
}

static bool my_sleep(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    double s = N(0);
    bool interrupted = false;
    if (s > 0) {
        long ms = (long)(s * 1000);
        if (ms > 60000) ms = 60000;
        // a fette di 50 ms: KILL QUERY e --timeout la interrompono (prima no: SLEEP(60) su molte righe teneva il
        // motore per ore). Come MySQL, una SLEEP interrotta vale 1
        while (ms > 0) {
            if (sv_cancel_now()) { interrupted = true; break; }
            long d = ms < 50 ? ms : 50;
#ifdef _WIN32
            sv_win_sleep((unsigned long)d);
#else
            struct timespec ts = { 0, d * 1000000L };
            nanosleep(&ts, NULL);
#endif
            ms -= d;
        }
    }
    if (interrupted) { ctx_error(c, "%s", "Query cancelled"); ev_null(out); return true; }
    ev_int(out, 0);
    return true;
}

static bool my_get_lock(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    const char* f = e->func;
    const size_t flen = strlen(f);
    // lock con nome della sessione (AUD-8: prima sempre 1 / NULL, nessuna mutua esclusione). Dentro una query
    // GET_LOCK non aspetta (aspettare con il motore preso fermerebbe chi deve rilasciare): l'attesa con timeout
    // la fa db_api per SELECT GET_LOCK(nome, secondi), e qui arriva il risultato già deciso
    int op = FIS("GET_LOCK") ? 0 : FIS("RELEASE_LOCK") ? 1 : FIS("IS_FREE_LOCK") ? 2 : 3;
    long long r;
    if (op == 0 && g_nl_preset != NL_NONE) { r = g_nl_preset; g_nl_preset = NL_NONE; }
    else r = g_nlock_hook ? g_nlock_hook(op, S(0)) : (op == 3 ? -1 : 1);
    if (r < 0) ev_null(out); else ev_int(out, r);
    return true;
}

static bool my_time_to_sec(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    MyDT t;
    if (!mydt_parse(S(0), &t)) { ev_null(out); return true; }
    ev_int(out, t.h * 3600LL + t.mi * 60 + t.s);
    return true;
}


// --- P4.30: UUID/INET6, AES, PERIOD_*, FORMAT_*, PASSWORD, JSON_VALUE/JSON_OVERLAPS, RANDOM_BYTES, BENCHMARK ---

// ── P4.30: UUID, IPv6, formati, password, AES, JSON_VALUE / JSON_OVERLAPS, RANDOM_BYTES, BENCHMARK ──

static int hexd(int ch) {
    return ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
}

// UUID in testo: 32 cifre, 8-4-4-4-12, o {8-4-4-4-12} (come MySQL)
static bool uuid_parse(const char* s, uint8_t b[16]) {
    size_t l = strlen(s);
    bool brace = l == 38 && s[0] == '{' && s[37] == '}';
    if (brace) { s++; l = 36; }
    if (l != 32 && l != 36) return false;
    int n = 0;
    for (size_t i = 0; i < l; i++) {
        if (l == 36 && (i == 8 || i == 13 || i == 18 || i == 23)) { if (s[i] != '-') return false; continue; }
        int h = hexd((unsigned char)s[i]);
        if (h < 0) return false;
        if (n & 1) b[n / 2] = (uint8_t)(b[n / 2] << 4 | h); else b[n / 2] = (uint8_t)h;
        n++;
    }
    return n == 32;
}

static bool ip4_parse(const char* s, uint8_t o[4]) {
    for (int k = 0; k < 4; k++) {
        int v = 0, d = 0;
        while (isdigit((unsigned char)*s) && d < 4) { v = v * 10 + (*s++ - '0'); d++; }
        if (!d || d > 3 || v > 255) return false;
        o[k] = (uint8_t)v;
        if (k < 3 && *s++ != '.') return false;
    }
    return *s == '\0';
}

static bool ip6_parse(const char* s, uint8_t o[16]) {
    uint8_t w[16];
    int n = 0, gap = -1;
    if (s[0] == ':') { if (s[1] != ':') return false; s += 2; gap = 0; if (!*s) goto done; }
    for (;;) {
        const char* q = s;
        int v = 0, d = 0;
        while (hexd((unsigned char)*q) >= 0 && d < 5) { v = v * 16 + hexd((unsigned char)*q++); d++; }
        if (*q == '.') {                                           // coda IPv4
            if (n > 12 || !ip4_parse(s, w + n)) return false;
            n += 4;
            break;
        }
        if (!d || d > 4 || n > 14) return false;
        w[n++] = (uint8_t)(v >> 8); w[n++] = (uint8_t)v;
        s = q;
        if (!*s) break;
        if (*s++ != ':') return false;
        if (*s == ':') { if (gap >= 0) return false; gap = n; s++; if (!*s) break; }
    }
done:
    if (gap < 0) { if (n != 16) return false; memcpy(o, w, 16); return true; }
    if (n > 14) return false;
    memset(o, 0, 16);
    memcpy(o, w, (size_t)gap);
    memcpy(o + 16 - (n - gap), w + gap, (size_t)(n - gap));
    return true;
}

// byte veri di un argomento (binesc.h) in buf; -1 se più di cap
static long bin_arg(const EvalVal* v, uint8_t* buf, size_t cap) {
    const char* s = ev_s(v);
    size_t l = strlen(s);
    if (l > cap) return -1;
    return (long)sv_bin_decode(s, l, (char*)buf);
}

static void bin_result(EvalCtx* c, EvalVal* out, const uint8_t* p, size_t n) {
    TextBuf tb = {0};
    for (size_t i = 0; i < n; i++) { char e2[2] = {0}; tb_put(&tb, e2, sv_bin_put(p[i], e2)); }
    if (!n) { ev_set_text(c, out, "", 0); return; }
    tb_result(c, out, &tb);
}

static bool my_uuid_to_bin(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    uint8_t b[16], r[16];
    if (!uuid_parse(S(0), b)) { ctx_error(c, "Incorrect string value: '%.64s' for function uuid_to_bin", S(0)); ev_null(out); return true; }
    if (na > 1 && I(1)) {                                          // swap: time-high e time-mid davanti (indici ordinati)
        memcpy(r, b + 6, 2); memcpy(r + 2, b + 4, 2); memcpy(r + 4, b, 4); memcpy(r + 8, b + 8, 8);
        memcpy(b, r, 16);
    }
    bin_result(c, out, b, 16);
    return true;
}

static bool my_bin_to_uuid(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    uint8_t b[64], r[16];
    if (bin_arg(&a[0], b, sizeof b) != 16) { ctx_error(c, "Incorrect string value: '%.64s' for function bin_to_uuid", S(0)); ev_null(out); return true; }
    if (na > 1 && I(1)) {
        memcpy(r, b + 4, 4); memcpy(r + 4, b + 2, 2); memcpy(r + 6, b, 2); memcpy(r + 8, b + 8, 8);
        memcpy(b, r, 16);
    }
    char t[40];
    snprintf(t, sizeof t, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    ev_set_text(c, out, t, 36);
    return true;
}

static bool my_is_uuid(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    uint8_t b[16];
    ev_int(out, uuid_parse(S(0), b));
    return true;
}

static bool my_inet6_aton(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    uint8_t o[16];
    if (ip4_parse(S(0), o)) bin_result(c, out, o, 4);
    else if (ip6_parse(S(0), o)) bin_result(c, out, o, 16);
    else ev_null(out);
    return true;
}

static bool my_inet6_ntoa(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    uint8_t b[64];
    char t[64];
    long n = a[0].is_num ? -1 : bin_arg(&a[0], b, sizeof b);
    if (n == 4) { snprintf(t, sizeof t, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]); ev_set_text(c, out, t, strlen(t)); return true; }
    if (n != 16) { ev_null(out); return true; }
    unsigned w[8];
    for (int i = 0; i < 8; i++) w[i] = (unsigned)b[2 * i] << 8 | b[2 * i + 1];
    int gs = -1, gl = 0;                                           // serie di zeri più lunga (la prima a parità)
    for (int i = 0; i < 8;) {
        if (w[i]) { i++; continue; }
        int j = i;
        while (j < 8 && !w[j]) j++;
        if (j - i > gl) { gs = i; gl = j - i; }
        i = j;
    }
    size_t k = 0;
    if (gs == 0 && (gl == 6 || (gl == 5 && w[5] == 0xffff))) {     // IPv4 compatibile / mappato
        k = (size_t)snprintf(t, sizeof t, gl == 6 ? "::%u.%u.%u.%u" : "::ffff:%u.%u.%u.%u", b[12], b[13], b[14], b[15]);
        ev_set_text(c, out, t, k);
        return true;
    }
    for (int i = 0; i < 8; i++) {
        if (i == gs) { if (i == 0) t[k++] = ':'; t[k++] = ':'; i += gl - 1; continue; }
        k += (size_t)snprintf(t + k, sizeof t - k, "%x", w[i]);
        if (i < 7) t[k++] = ':';
    }
    t[k] = '\0';
    ev_set_text(c, out, t, k);
    return true;
}

static bool my_is_ip(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    uint8_t o[16];
    ev_int(out, e->func[6] == '4' ? ip4_parse(S(0), o) : ip6_parse(S(0), o));   // IS_IPV4 / IS_IPV6
    return true;
}

// AES-128 (FIPS-197), solo cifratura e decifratura di un blocco: AES_ENCRYPT / AES_DECRYPT in modo aes-128-ecb (il
// predefinito di MySQL, block_encryption_mode). shortcut: niente CBC/IV né chiavi 192/256, aggiungerli se un client li chiede
static const uint8_t AES_SB[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16 };

static uint8_t aes_xt(uint8_t x) { return (uint8_t)(x << 1 ^ (x >> 7) * 0x1b); }
static uint8_t aes_mul(uint8_t x, uint8_t y) {
    uint8_t r = 0;
    for (; y; y >>= 1, x = aes_xt(x)) if (y & 1) r ^= x;
    return r;
}

static void aes_expand(const uint8_t key[16], uint8_t rk[176]) {
    memcpy(rk, key, 16);
    uint8_t rcon = 1;
    for (int i = 16; i < 176; i += 4) {
        uint8_t t[4] = { rk[i - 4], rk[i - 3], rk[i - 2], rk[i - 1] };
        if (i % 16 == 0) {
            uint8_t u = t[0];
            t[0] = (uint8_t)(AES_SB[t[1]] ^ rcon); t[1] = AES_SB[t[2]]; t[2] = AES_SB[t[3]]; t[3] = AES_SB[u];
            rcon = aes_xt(rcon);
        }
        for (int k = 0; k < 4; k++) rk[i + k] = rk[i - 16 + k] ^ t[k];
    }
}

// inv: S-box inversa (solo in decifratura), calcolata dal chiamante per non avere stato globale da inizializzare
static void aes_block(const uint8_t rk[176], uint8_t s[16], const uint8_t* inv) {
    bool dec = inv != NULL;
    for (int r = 0; r <= 10; r++) {
        int rr = dec ? 10 - r : r;
        if (dec && r > 0) {                                        // inversa: InvShiftRows, InvSubBytes, chiave, InvMixColumns
            uint8_t t[16];
            for (int i = 0; i < 16; i++) t[(i + 4 * (i % 4)) % 16] = s[i];
            for (int i = 0; i < 16; i++) s[i] = inv[t[i]];
        } else if (!dec && r > 0) {                                // SubBytes, ShiftRows, MixColumns (non all'ultimo giro)
            uint8_t t[16];
            for (int i = 0; i < 16; i++) t[i] = AES_SB[s[(i + 4 * (i % 4)) % 16]];
            memcpy(s, t, 16);
            if (r < 10) for (int col = 0; col < 16; col += 4) {
                uint8_t a0 = s[col], a1 = s[col + 1], a2 = s[col + 2], a3 = s[col + 3], x = a0 ^ a1 ^ a2 ^ a3;
                s[col] ^= x ^ aes_xt(a0 ^ a1); s[col + 1] ^= x ^ aes_xt(a1 ^ a2);
                s[col + 2] ^= x ^ aes_xt(a2 ^ a3); s[col + 3] ^= x ^ aes_xt(a3 ^ a0);
            }
        }
        for (int i = 0; i < 16; i++) s[i] ^= rk[16 * rr + i];
        if (dec && r > 0 && r < 10) for (int col = 0; col < 16; col += 4) {
            uint8_t a0 = s[col], a1 = s[col + 1], a2 = s[col + 2], a3 = s[col + 3];
            s[col]     = aes_mul(a0, 14) ^ aes_mul(a1, 11) ^ aes_mul(a2, 13) ^ aes_mul(a3, 9);
            s[col + 1] = aes_mul(a0, 9) ^ aes_mul(a1, 14) ^ aes_mul(a2, 11) ^ aes_mul(a3, 13);
            s[col + 2] = aes_mul(a0, 13) ^ aes_mul(a1, 9) ^ aes_mul(a2, 14) ^ aes_mul(a3, 11);
            s[col + 3] = aes_mul(a0, 11) ^ aes_mul(a1, 13) ^ aes_mul(a2, 9) ^ aes_mul(a3, 14);
        }
    }
}

// AES_ENCRYPT(s, chiave) / AES_DECRYPT(s, chiave): chiave piegata su 16 byte (XOR, come MySQL), riempimento PKCS#7;
// un riempimento sbagliato in decifratura dà NULL
static bool my_aes(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    bool dec = e->func[4] == 'D';
    const char* s0 = S(0);
    const char* k0 = S(1);
    size_t l0 = strlen(s0), kl0 = strlen(k0);
    uint8_t* buf = sv_malloc(l0 + 16);
    uint8_t* key = sv_malloc(kl0 + 1);
    if (!buf || !key) { free(buf); free(key); ev_null(out); return true; }
    size_t n = sv_bin_decode(s0, l0, (char*)buf), kl = sv_bin_decode(k0, kl0, (char*)key);
    uint8_t rkey[16] = {0}, rk[176];
    for (size_t i = 0; i < kl; i++) rkey[i % 16] ^= key[i];
    free(key);
    aes_expand(rkey, rk);
    if (!dec) { uint8_t p = (uint8_t)(16 - n % 16); memset(buf + n, p, p); n += p; }
    else if (!n || n % 16) { free(buf); ev_null(out); return true; }
    uint8_t inv[256];
    for (int i = 0; i < 256; i++) inv[AES_SB[i]] = (uint8_t)i;
    for (size_t i = 0; i < n; i += 16) aes_block(rk, buf + i, dec ? inv : NULL);
    if (dec) {
        uint8_t p = buf[n - 1];
        bool ok = p >= 1 && p <= 16;
        for (size_t i = 0; ok && i < p; i++) ok = buf[n - 1 - i] == p;
        if (!ok) { free(buf); ev_null(out); return true; }
        n -= p;
    }
    bin_result(c, out, buf, n);
    free(buf);
    return true;
}

static bool my_bit_count(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    uint64_t v = (uint64_t)(a[0].is_unsigned || N(0) > 9.2e18 ? (uint64_t)N(0) : (uint64_t)I(0));
    int n = 0;
    for (; v; v &= v - 1) n++;
    ev_int(out, n);
    return true;
}

// PERIOD_ADD(P, N) / PERIOD_DIFF(P1, P2): periodi YYMM o YYYYMM (YY < 70 = 20YY)
static long long period_months(long long p) {
    long long y = p / 100, m = p % 100;
    if (y < 70) y += 2000; else if (y < 100) y += 1900;
    return y * 12 + m - 1;
}

static bool my_period(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    if (e->func[7] == 'D') { ev_int(out, period_months(I(0)) - period_months(I(1))); return true; }
    if (!I(0)) { ev_int(out, 0); return true; }
    long long m = period_months(I(0)) + I(1);
    ev_int(out, m / 12 * 100 + m % 12 + 1);
    return true;
}

static bool my_format_bytes(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    static const char* const U[] = { "KiB", "MiB", "GiB", "TiB", "PiB", "EiB" };
    double v = N(0), x = fabs(v);
    char t[64];
    int u = -1;
    while (x >= 1024 && u < 5) { x /= 1024; v /= 1024; u++; }
    if (u < 0) snprintf(t, sizeof t, "%.0f bytes", v); else snprintf(t, sizeof t, "%.2f %s", v, U[u]);
    ev_set_text(c, out, t, strlen(t));
    return true;
}

static bool my_format_pico_time(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    static const struct { double div; const char* u; } T[] = {
        { 1e3, "ns" }, { 1e6, "us" }, { 1e9, "ms" }, { 1e12, "s" }, { 6e13, "min" }, { 3.6e15, "h" }, { 8.64e16, "d" } };
    double v = N(0);
    char t[64];
    int u = -1;
    for (int i = 0; i < 7; i++) if (fabs(v) >= T[i].div) u = i;
    if (u < 0) snprintf(t, sizeof t, "%.0f ps", v); else snprintf(t, sizeof t, "%.2f %s", v / T[u].div, T[u].u);
    ev_set_text(c, out, t, strlen(t));
    return true;
}

// GET_FORMAT(DATE|TIME|DATETIME|TIMESTAMP, 'USA'|'JIS'|'ISO'|'EUR'|'INTERNAL'): il parser passa il tipo come testo
static bool my_get_format(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    static const char* const R[3][5] = {   // USA, JIS, ISO, EUR, INTERNAL
        { "%m.%d.%Y", "%Y-%m-%d", "%Y-%m-%d", "%d.%m.%Y", "%Y%m%d" },
        { "%Y-%m-%d %H.%i.%s", "%Y-%m-%d %H:%i:%s", "%Y-%m-%d %H:%i:%s", "%Y-%m-%d %H.%i.%s", "%Y%m%d%H%i%s" },
        { "%h:%i:%s %p", "%H:%i:%s", "%H:%i:%s", "%H.%i.%s", "%H%i%s" } };
    static const char* const W[] = { "USA", "JIS", "ISO", "EUR", "INTERNAL" };
    const char* t = S(0);
    int r = !strcasecmp(t, "DATE") ? 0 : !strcasecmp(t, "DATETIME") || !strcasecmp(t, "TIMESTAMP") ? 1 : !strcasecmp(t, "TIME") ? 2 : -1;
    for (int w = 0; r >= 0 && w < 5; w++)
        if (!strcasecmp(S(1), W[w])) { ev_set_text(c, out, R[r][w], strlen(R[r][w])); return true; }
    ev_null(out);
    return true;
}

static bool my_name_const(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    if (a[1].null) ev_null(out); else ev_copy(out, &a[1]);
    return true;
}

// COERCIBILITY: 2 colonna, 4 letterale testo, 5 numero, 6 NULL (i valori di MySQL)
static bool my_coercibility(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    int t = e->args[0]->type;
    ev_int(out, t == EXPR_NULL ? 6 : t == EXPR_INT || t == EXPR_FLOAT ? 5 : t == EXPR_COLUMN ? 2 : 4);
    return true;
}

// VALIDATE_PASSWORD_STRENGTH: 0 / 25 / 50 / 100 come il componente validate_password (senza dizionario)
static bool my_pw_strength(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    const char* s = S(0);
    size_t l = strlen(s);
    int dg = 0, lo = 0, up = 0, sp = 0;
    for (const unsigned char* p = (const unsigned char*)s; *p; p++)
        if (isdigit(*p)) dg = 1; else if (islower(*p)) lo = 1; else if (isupper(*p)) up = 1; else sp = 1;
    ev_int(out, l < 4 ? 0 : l < 8 ? 25 : dg && lo && up && sp ? 100 : 50);
    return true;
}

// PASSWORD(s): hash mysql_native_password, '*' + SHA1(SHA1(s)) in esadecimale maiuscolo; deprecata come in MySQL 5.7
static bool my_password(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    static const char H[] = "0123456789ABCDEF";
    const char* s = S(0);
    executor_warning(1681, "%s", "'PASSWORD' is deprecated and will be removed in a future release.");
    if (!*s) { ev_set_text(c, out, "", 0); return true; }
    uint8_t h1[20], h2[20];
    auth_sha1(s, strlen(s), h1);
    auth_sha1(h1, 20, h2);
    char t[42];
    t[0] = '*';
    for (int i = 0; i < 20; i++) { t[1 + 2 * i] = H[h2[i] >> 4]; t[2 + 2 * i] = H[h2[i] & 15]; }
    ev_set_text(c, out, t, 41);
    return true;
}

// shortcut: secure_file_priv non si configura, LOAD_FILE è sempre disabilitata (NULL); aggiungere l'impostazione se chiesta
static bool my_load_file(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    ev_null(out);
    return true;
}

// JSON_VALUE(doc, path): lo scalare al percorso, senza virgolette; NULL se assente, oggetto/array o null (NULL ON EMPTY/ERROR)
static bool my_json_value(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    (void)na;
    if (!sj_valid(S(0))) { ctx_error(c, "Invalid JSON text in argument 1 to function %s", e->func); ev_null(out); return true; }
    const char* v; size_t vl;
    if (!sj_extract(S(0), S(1), &v, &vl)) { ev_null(out); return true; }
    const char* t = sj_type(v, vl);
    if (!strcmp(t, "OBJECT") || !strcmp(t, "ARRAY") || !strcmp(t, "NULL")) { ev_null(out); return true; }
    if (strcmp(t, "STRING")) { ev_set_text(c, out, v, vl); return true; }
    char* u = sj_unquote(v, vl);
    if (!u) { ev_null(out); return true; }
    ev_set_text(c, out, u, strlen(u));
    free(u);
    return true;
}


// JSON_OVERLAPS: due oggetti hanno una coppia chiave/valore in comune; altrimenti un elemento comune (un non-array vale come [x])
static bool my_json_overlaps(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    (void)na;
    for (int k = 0; k < 2; k++)
        if (!sj_valid(S(k))) { ctx_error(c, k ? "Invalid JSON text in argument 2 to function %s" : "Invalid JSON text in argument 1 to function %s", e->func); ev_null(out); return true; }
    const char* d[2] = { S(0), S(1) };
    const char* t0 = sj_type(d[0], strlen(d[0]));
    const char* t1 = sj_type(d[1], strlen(d[1]));
    bool hit = false;
    if (!strcmp(t0, "OBJECT") && !strcmp(t1, "OBJECT")) {
        char* keys = sj_keys(d[0], strlen(d[0]));            // ["a", "b"]
        int nk = keys ? sj_length(keys, strlen(keys)) : 0;
        for (int i = 0; i < nk && !hit; i++) {
            char ip[32]; snprintf(ip, sizeof(ip), "$[%d]", i);
            const char* kv; size_t kl;
            if (!sj_extract(keys, ip, &kv, &kl)) continue;
            size_t pl = kl + 3;
            char* path = sv_malloc(pl);
            if (!path) break;
            snprintf(path, pl, "$.%.*s", (int)kl, kv);       // la chiave è già tra virgolette
            const char *v0, *v1; size_t l0, l1;
            if (sj_extract(d[0], path, &v0, &l0) && sj_extract(d[1], path, &v1, &l1)) {
                char* n0 = sj_normalize(v0, l0); char* n1 = sj_normalize(v1, l1);
                hit = n0 && n1 && !strcmp(n0, n1);
                free(n0); free(n1);
            }
            free(path);
        }
        free(keys);
        ev_int(out, hit);
        return true;
    }
    // shortcut: confronto O(n·m) degli elementi normalizzati, va bene per array piccoli; con array grandi un insieme di hash
    bool arr0 = !strcmp(t0, "ARRAY"), arr1 = !strcmp(t1, "ARRAY");
    int n0 = arr0 ? sj_length(d[0], strlen(d[0])) : 1;
    int n1 = arr1 ? sj_length(d[1], strlen(d[1])) : 1;
    for (int i = 0; i < n0 && !hit; i++) {
        const char* v0 = d[0]; size_t l0 = strlen(d[0]);
        char ip[32];
        if (arr0) { snprintf(ip, sizeof(ip), "$[%d]", i); if (!sj_extract(d[0], ip, &v0, &l0)) continue; }
        char* x = sj_normalize(v0, l0);
        for (int j = 0; x && j < n1 && !hit; j++) {
            const char* v1 = d[1]; size_t l1 = strlen(d[1]);
            if (arr1) { snprintf(ip, sizeof(ip), "$[%d]", j); if (!sj_extract(d[1], ip, &v1, &l1)) continue; }
            char* y = sj_normalize(v1, l1);
            hit = y && !strcmp(x, y);
            free(y);
        }
        free(x);
    }
    ev_int(out, hit);
    return true;
}

static bool my_random_bytes(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    (void)e; (void)na;
    long long n = I(0);
    if (n < 1 || n > 1024) { ctx_error(c, "%s", "length value is out of range in 'random_bytes'"); ev_null(out); return true; }
    uint8_t buf[1024];
    if (!auth_random_bytes(buf, (size_t)n)) { ctx_error(c, "%s", "random_bytes: no entropy source"); ev_null(out); return true; }
    bin_result(c, out, buf, (size_t)n);
    return true;
}

// BENCHMARK(count, expr): valuta expr count volte (la prima l'ha già fatta eval_mysql_vals) e restituisce 0
static bool my_benchmark(ASTExpr* e, EvalCtx* c, EvalVal* out, EvalVal* a, int na) {
    (void)na;
    if (a[0].null || I(0) < 0) { ev_null(out); return true; }
    for (long long i = 1; i < I(0); i++) {
        if (sv_cancel_now()) { ctx_error(c, "%s", "Query execution was interrupted"); ev_null(out); return true; }
        EvalVal t;
        eval_expr(e->args[1], c, &t);
    }
    ev_int(out, 0);
    return true;
}

const MyFuncDef g_my_funcs[] = {
    { "LOCATE", my_locate },
    { "INSTR", my_locate },
    { "LPAD", my_lpad },
    { "RPAD", my_lpad },
    { "REPEAT", my_repeat },
    { "SPACE", my_repeat },
    { "FIELD", my_field },
    { "FIND_IN_SET", my_find_in_set },
    { "ELT", my_elt },
    { "SUBSTRING_INDEX", my_substring_index },
    { "ASCII", my_ascii },
    { "ORD", my_ord },
    { "CHAR", my_char },
    { "HEX", my_hex },
    { "UNHEX", my_unhex },
    { "MD5", my_md5 },
    { "SHA1", my_md5 },
    { "SHA", my_md5 },
    { "SHA2", my_md5 },
    { "TO_BASE64", my_to_base64 },
    { "FROM_BASE64", my_from_base64 },
    { "QUOTE", my_quote },
    { "STRCMP", my_strcmp },
    { "FORMAT", my_format },
    { "BIT_LENGTH", my_bit_length },
    { "OCTET_LENGTH", my_octet_length },
    { "CHARSET", my_charset },
    { "COLLATION", my_collation },
    { "REGEXP_LIKE", NULL },
    { "REGEXP_REPLACE", NULL },
    { "REGEXP_SUBSTR", NULL },
    { "REGEXP_INSTR", NULL },
    { "TRIM_EX", my_trim_ex },
    { "BIN", my_bin },
    { "OCT", my_bin },
    { "CRC32", my_crc32 },
    { "INET_ATON", my_inet_aton },
    { "INET_NTOA", my_inet_ntoa },
    { "RAND", my_rand },
    { "EXP", NULL },
    { "LN", NULL },
    { "LOG", my_log },
    { "LOG10", NULL },
    { "LOG2", NULL },
    { "TRUNCATE", my_truncate },
    { "GREATEST", my_greatest },
    { "LEAST", my_greatest },
    { "RADIANS", NULL },
    { "DEGREES", NULL },
    { "SIN", NULL },
    { "COS", NULL },
    { "TAN", NULL },
    { "COT", NULL },
    { "ASIN", NULL },
    { "ACOS", NULL },
    { "ATAN", my_atan },
    { "ATAN2", my_atan },
    { "INTDIV", my_intdiv },
    { "DATE_FORMAT", NULL },
    { "TIME_FORMAT", NULL },
    { "STR_TO_DATE", my_str_to_date },
    { "UNIX_TIMESTAMP", my_unix_timestamp },
    { "FROM_UNIXTIME", my_from_unixtime },
    { "DATE", NULL },
    { "TIME", NULL },
    { "HOUR", NULL },
    { "MINUTE", NULL },
    { "SECOND", NULL },
    { "MICROSECOND", NULL },
    { "DAYOFWEEK", NULL },
    { "DAYOFMONTH", NULL },
    { "DAYOFYEAR", NULL },
    { "WEEKDAY", NULL },
    { "WEEK", NULL },
    { "WEEKOFYEAR", NULL },
    { "YEARWEEK", NULL },
    { "QUARTER", NULL },
    { "MONTHNAME", NULL },
    { "DAYNAME", NULL },
    { "LAST_DAY", NULL },
    { "DATEDIFF", my_datediff },
    { "TIMEDIFF", my_timediff },
    { "TIMESTAMPDIFF", my_timestampdiff },
    { "DATE_ADD", my_date_add },
    { "DATE_SUB", my_date_add },
    { "ADDDATE", my_date_add },
    { "SUBDATE", my_date_add },
    { "__INTERVAL", my___interval },
    { "EXTRACT", NULL },
    { "MAKEDATE", my_makedate },
    { "MAKETIME", my_maketime },
    { "TO_DAYS", NULL },
    { "FROM_DAYS", my_from_days },
    { "TO_SECONDS", NULL },
    { "SEC_TO_TIME", my_sec_to_time },
    { "TIME_TO_SEC", my_time_to_sec },
    { "CONVERT_TZ", my_convert_tz },
    { "CAST", my_cast },
    { "SLEEP", my_sleep },
    { "GET_LOCK", my_get_lock },
    { "RELEASE_LOCK", my_get_lock },
    { "IS_FREE_LOCK", my_get_lock },
    { "IS_USED_LOCK", my_get_lock },
    { "ANY_VALUE", my_any_value },
    { "ISNULL", my_isnull },
    { "VALUES", my_any_value },
    { "LAST_INSERT_ID", my_last_insert_id },
    { "CHAR_LENGTH_BYTES", NULL },
    { "INSERT", my_insert },
    { "ST_GEOMFROMTEXT", geo_from_text },
    { "ST_GEOMETRYFROMTEXT", geo_from_text },
    { "ST_POINTFROMTEXT", geo_from_text },
    { "ST_LINEFROMTEXT", geo_from_text },
    { "ST_LINESTRINGFROMTEXT", geo_from_text },
    { "ST_POLYFROMTEXT", geo_from_text },
    { "ST_POLYGONFROMTEXT", geo_from_text },
    { "ST_MPOINTFROMTEXT", geo_from_text },
    { "ST_MULTIPOINTFROMTEXT", geo_from_text },
    { "ST_MLINEFROMTEXT", geo_from_text },
    { "ST_MULTILINESTRINGFROMTEXT", geo_from_text },
    { "ST_MPOLYFROMTEXT", geo_from_text },
    { "ST_MULTIPOLYGONFROMTEXT", geo_from_text },
    { "ST_GEOMCOLLFROMTEXT", geo_from_text },
    { "ST_GEOMETRYCOLLECTIONFROMTEXT", geo_from_text },
    { "ST_GEOMCOLLFROMTXT", geo_from_text },
    { "GEOMFROMTEXT", geo_from_text },
    { "POINTFROMTEXT", geo_from_text },
    { "POLYGONFROMTEXT", geo_from_text },
    { "LINESTRINGFROMTEXT", geo_from_text },
    { "ST_GEOMFROMWKB", geo_from_wkb },
    { "ST_GEOMETRYFROMWKB", geo_from_wkb },
    { "ST_POINTFROMWKB", geo_from_wkb },
    { "ST_LINEFROMWKB", geo_from_wkb },
    { "ST_POLYFROMWKB", geo_from_wkb },
    { "GEOMFROMWKB", geo_from_wkb },
    { "POINT", geo_point },
    { "ST_ASTEXT", geo_as },
    { "ST_ASWKT", geo_as },
    { "ASTEXT", geo_as },
    { "ASWKT", geo_as },
    { "ST_ASBINARY", geo_as },
    { "ST_ASWKB", geo_as },
    { "ASBINARY", geo_as },
    { "ASWKB", geo_as },
    { "ST_ASGEOJSON", geo_as },
    { "ST_X", geo_xy },
    { "ST_Y", geo_xy },
    { "ST_LATITUDE", geo_xy },
    { "ST_LONGITUDE", geo_xy },
    { "X", geo_xy },
    { "Y", geo_xy },
    { "ST_SRID", geo_srid },
    { "SRID", geo_srid },
    { "ST_GEOMETRYTYPE", geo_type },
    { "GEOMETRYTYPE", geo_type },
    { "ST_DISTANCE", geo_distance },
    { "ST_DISTANCE_SPHERE", geo_distance_sphere },
    { "STRING_TO_VECTOR", vec_fromtext }, { "TO_VECTOR", vec_fromtext }, { "VEC_FROMTEXT", vec_fromtext },
    { "VECTOR_TO_STRING", vec_tostring }, { "FROM_VECTOR", vec_tostring }, { "VEC_TOTEXT", vec_fromtext },
    { "VECTOR_DIM", vec_dim }, { "DISTANCE", vec_distance }, { "VECTOR_DISTANCE", vec_distance },
    { "VEC_DISTANCE_EUCLIDEAN", vec_distance_euclidean }, { "VEC_DISTANCE_COSINE", vec_distance_cosine },
    { "MBRCONTAINS", geo_mbr_rel },
    { "MBRWITHIN", geo_mbr_rel },
    { "MBRINTERSECTS", geo_mbr_rel },
    { "MBRDISJOINT", geo_mbr_rel },
    { "MBRCOVERS", geo_mbr_rel },
    { "MBRCOVEREDBY", geo_mbr_rel },
    { "MBREQUALS", geo_mbr_rel },
    { "MBROVERLAPS", geo_mbr_rel },
    { "MBRTOUCHES", geo_mbr_rel },
    { "ST_CONTAINS", geo_contains },
    { "ST_WITHIN", geo_contains },
    { "ST_INTERSECTS", geo_contains },
    { "ST_DISJOINT", geo_contains },
    { "ST_EQUALS", geo_contains },
    { "ST_AREA", geo_measure },
    { "ST_LENGTH", geo_measure },
    { "AREA", geo_measure },
    { "GLENGTH", geo_measure },
    { "UUID_TO_BIN", my_uuid_to_bin },
    { "BIN_TO_UUID", my_bin_to_uuid },
    { "IS_UUID", my_is_uuid },
    { "INET6_ATON", my_inet6_aton },
    { "INET6_NTOA", my_inet6_ntoa },
    { "IS_IPV4", my_is_ip },
    { "IS_IPV6", my_is_ip },
    { "AES_ENCRYPT", my_aes },
    { "AES_DECRYPT", my_aes },
    { "BIT_COUNT", my_bit_count },
    { "PERIOD_ADD", my_period },
    { "PERIOD_DIFF", my_period },
    { "FORMAT_BYTES", my_format_bytes },
    { "FORMAT_PICO_TIME", my_format_pico_time },
    { "GET_FORMAT", my_get_format },
    { "NAME_CONST", my_name_const },
    { "COERCIBILITY", my_coercibility },
    { "VALIDATE_PASSWORD_STRENGTH", my_pw_strength },
    { "PASSWORD", my_password },
    { "LOAD_FILE", my_load_file },
    { "JSON_VALUE", my_json_value },
    { "JSON_OVERLAPS", my_json_overlaps },
    { "RANDOM_BYTES", my_random_bytes },
    { "BENCHMARK", my_benchmark },
};
const int g_my_nfuncs = (int)(sizeof(g_my_funcs) / sizeof(g_my_funcs[0]));
